# Healthy GPU shutdown uses the pinned firmware and platform sequence

The native GPU backend (`platform/a733/gpu_backend.c`) implements the orderly shutdown contract derived from the pinned PowerVR and A733 platform sources. It closes new job admission, obtains fresh forced-idle and forced power-off acknowledgements, verifies the firmware's independent power-state word after each acknowledgement, runs the 14-step `RGXStop` hardware idle checks (without asserting soft reset in the healthy path), and completes A733 platform power-off. Only after all of those steps succeed does the backend invalidate cached firmware backing and return its memory adapter to `OFFLINE`.

This healthy shutdown contract runs on the board across compute, off-screen Vulkan rendering, and ten repeated open/job/close lifecycles ([GPU status](status/gpu.md), [owner lifecycle evidence](evidence/gpu-owner-events.jsonl), [firmware-stop evidence](evidence/gpu-firmware-stop.jsonl)). It applies only to a healthy device with intact firmware control and owned backing. Failed commands, uncertain Direct Memory Access (DMA), transport loss, or deadline expiry retain all backing and ownership and require recovery ([GPU recovery](gpu-recovery.md)). Observing `TOP5` or `CORE6` powered off on its own never satisfies this contract.

## Firmware state distinguishes acceptance from a denied transition

Each power command begins by clearing the shared 32-bit power-sync word. In `gpu_backend.c:sync_read()`, completion requires that word to equal `1`, after which the native memory adapter reads the firmware system-data power state (`ePowState`) at byte offset `8`. Forced idle requires state `2` (`FORCED_IDLE`), and forced power-off requires state `0` (`POW_OFF`, meaning idle and ready for power removal). Because firmware can write a sync acknowledgement even when denying a transition, any mismatched state latches `A733_GPU_BACKEND_STATE` before hardware teardown begins.

`pvr_gpu_stop.c` keeps firmware event and command-return servicing active through both power handshakes, then retires control and the Kernel Command Control Buffer (KCCB) before executing the 14-step vendor `RGXStop` sequence (`0x8a8`/`0x8b0` interrupt ack, Sidekick and System-Level Cache idle, thread-0 Data Master association clears, Bus Interface and external-read idle checks, and GARTEN idle). In healthy shutdown, platform OFF removes power directly without writing `SOFT_RESET`. Only the separate unacknowledged recovery path (`pvr_gpu_stop_init_unacknowledged`) appends a full `SOFT_RESET` write and fencing read after those idle checks ([recovery reset readback](designs/gpu-recovery-reset-readback.md)).

## Platform power-off advances without blocking the service worker

In `PVR_GPU_STOP_ISOLATE`, the backend starts `a733_gpu_platform_off_begin` once and advances teardown asynchronously through `isolate_poll` (`a733_gpu_platform_off_poll`), yielding to the service worker while `CORE6`, `TOP5`, clocks, and resource release complete. One absolute `CLOSE` deadline covers both firmware handshakes, all hardware idle checks, and platform power-off.

Before calling `a733_gpu_memory_reclaim` and entering `A733_GPU_BACKEND_ISOLATED`, `isolate_poll` requires `power->phase == A733_GPU_PLATFORM_OFF`, `power->token == 0`, and `power->delegated == 0`, verified before the deadline. Any callback failure, invalid status, backward clock read, or deadline expiry latches failure and halts further stop callbacks. If `a733_gpu_resources_release` already completed before a late clock failure, `power->token` still clears to `0` so resource bookkeeping stays accurate. Parent firmware reservations stay pinned through normal `CLOSE`, and copied application outputs remain owned by the caller.

An optional synchronous `external.isolate` override remains supported for host test harnesses. It must return `1` and leave the same `OFF` and zero-token invariants. Neither pinned normal GPU shutdown path requires a separate NoC System Interconnect (NSI) request-block API.

## Pinned sources define the healthy sequence

All reference lines come from board kernel revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` (retaining original license notices in the local source cache).

- `bsp/drivers/gpu/imagination/pvr_power.c` (lines `94–111` and `353–376`) defines forced-idle and power-off synchronization followed by platform power-off.
- `bsp/modules/gpu/img-bxm/linux/rogue_km/services/server/devices/rogue/rgxstartstop.c` (lines `992–1241`) and upstream `pvr_fw_startstop.c` (lines `205–322`) define the MIPS hardware idle checks and recovery reset sequence.
- `bsp/modules/gpu/img-bxm/linux/rogue_km/services/server/devices/rgxpower.c` (lines `414–436` and `1613–1628`) checks independent `POW_OFF` and `FORCED_IDLE` firmware states after acknowledgement.
- `pvr_rogue_fwif.h` defines `ePowState` at system-data offset `8` and the power-state enum values, and `bsp/drivers/pm_domain/pck600_domains.c` defines the A733 `TOP5` domain request and status sequence.

## Software and board evidence

Historical standalone integration artifacts live under `~/.cache/sunstoneos/evidence/gpu-returning-integration-20261018/`, including 120 sanitizer retained-failure cases and native instruction-model checks covering both firmware power states, denied transitions, invalid acknowledgements, pending teardown, expiry, and completed-release retention. Active host tests (`checks/gpu-queue.py`, `checks/event-gpu-nospin.py`, and `checks/os-gpu-quiesce.py`) and board runs in [gpu-owner-events.jsonl](evidence/gpu-owner-events.jsonl), [gpu-firmware-stop.jsonl](evidence/gpu-firmware-stop.jsonl), and [gpu.jsonl](evidence/gpu.jsonl) exercise healthy shutdown and rail restoration on hardware, while recovery from an unresponsive GPU with active external DMA remains open.
