# Bounded GPU shutdown and resource retention

The native GPU shutdown controller (`drivers/gpu/pvr_gpu_stop.c`, `include/pvr_gpu_stop.h`) executes both healthy firmware shutdown and unacknowledged recovery teardown. In normal shutdown, it sends forced-idle and forced power-off commands, waits for firmware acknowledgements, runs the 14-step vendor `RGXStop` hardware idle sequence, and invokes platform power-off. Both healthy shutdown and injected-timeout unacknowledged recovery run on the board in the integrated OS ([GPU status](status/gpu.md), [firmware-stop design](designs/gpu-firmware-stop.md), [recovery reset readback](designs/gpu-recovery-reset-readback.md)). Arbitrary stuck-device recovery with external memory traffic in flight remains open.

Readers should be familiar with device reset sequences and shared ring queues. `pvr_gpu_stop_init` starts from a `READY` [firmware control component](gpu-control.md) with an `ACTIVE` command queue. Before calling it, the owner must close application admission, keep power and every device-visible buffer reserved, serialize all control and queue operations on the shutdown worker, and keep event handlers registered until both firmware handshakes finish.

In the integrated OS (`SUNSTONE_A733_OS`), the controller uses [nonspinning owner waits](designs/gpu-owner-events.md). Each unsatisfied power-sync read or register poll records a `50 µs` retry timer (`A733_GPU_OBSERVE_US`) and returns `PVR_GPU_STOP_AGAIN` so the service worker releases its transport lock before sleeping. Non-OS diagnostic builds retain bounded in-call spin loops (`A733_GPU_SPIN_US` = `50 µs`, yielding if the clock stalls for `1,024` consecutive samples).

## Separate firmware acknowledgements precede the hardware idle checks

Normal shutdown (`pvr_gpu_stop_init` and `pvr_gpu_stop_poll`) advances through six stages.

1. Clear and publish the shared 32-bit power-sync word, then submit an 88-byte forced-idle power command (type 107, request 2, value 1).
2. Service up to four firmware events and one command-return scan per poll while acquiring the power-sync word until firmware writes a nonzero acknowledgement.
3. Clear and publish the power-sync word again, submit the forced power-off command (type 107, request 1, value 1), and wait for its separate acknowledgement.
4. Call `pvr_gpu_control_retire` to retire both the control component and the kernel command queue, preventing any further queue or interrupt traffic through them.
5. Run the 14-step MIPS hardware idle sequence matching the vendor DDK `RGXStop`.
6. Start platform power-off through `ops.isolate` once, optionally polling `ops.isolate_poll` until it returns `1`, and enter `PVR_GPU_STOP_STOPPED` only after completion before the deadline.

The power-sync word lives in its own firmware resource ([firmware state layout](gpu-fw-state.md)). A Kernel Command Control Buffer (KCCB) return slot is tracked independently from the power-sync acknowledgement. The controller collects a completed return when present and rejects any value other than `1`, without requiring the return slot to precede the power-sync acknowledgement.

One absolute deadline governs both handshakes, all hardware idle polls, and platform isolation. If the KCCB is full when submitting a power command, the controller services up to four events and one return scan before retrying on the next poll. The owner must keep collecting unrelated command completions so queue slots free up during shutdown.

## Idle checks and platform isolation have distinct roles

The hardware register sequence follows the vendor Driver Development Kit (DDK) `RGXStop` for a MIPS core (`rgxstartstop.c:992–1241` at kernel revision `2ac08e8c`, detailed in [firmware-stop design](designs/gpu-firmware-stop.md)).

1. Read MIPS wrapper interrupt status (`0x8a8`) and, if bit 0 is set, write `1` to clear it (`0x8b0`), matching `RGXAckIrqMIPS` (`rgxinit.c:420–462`).
2. Poll `SIDEKICK_IDLE` (`0x3c8`, mask `0x78` == `0x78`) and system-level cache `SLC_IDLE` (`0x3898`, mask `0xff` == `0xff`).
3. Clear the thread-0 interrupt and background Data Master (DM) associations (`0xb40` and `0xb30` to `0`). Thread-1 associations apply only to META cores (Imagination's earlier firmware processor) and are omitted.
4. Poll Bus Interface `BIF_STATUS_MMU` (`0x1358`), `BIFPM_STATUS_MMU` (`0x1350`), `BIF_READS_EXT_STATUS` (`0x1320`, included unless firmware feature bit 69 `XT_TOP_INFRASTRUCTURE` is set), `BIFPM_READS_EXT_STATUS` (`0x1338`), and `SLC_STATUS1` (`0x3870`, 64-bit) to `0`, then re-poll `SLC_IDLE` (`0x3898`), `SIDEKICK_IDLE` (`0x3c8`, mask `0x78`), and GARTEN idle (`0x3c8`, bit 2).

For the pinned A733 firmware, this yields 14 steps. Unlike upstream Linux, the vendor healthy stop asserts no `SOFT_RESET` because platform OFF removes power immediately afterward. Each hardware-stage poll performs one register step per call, and writes complete before returning.

In the native backend (`platform/a733/gpu_backend.c`), `sync_read` independently checks the firmware's system-data power state after each acknowledgement (`2` for `FORCED_IDLE` and `0` for `POW_OFF`) before allowing teardown, and `isolate`/`isolate_poll` drive A733 platform power-off ([healthy GPU shutdown](gpu-isolation.md)). The stop controller frees no memory itself. Successful shutdown authorizes firmware-memory reclaim only after the full healthy contract, and does not guarantee completion of cancelled jobs or CPU cache visibility of application outputs.

## Retirement closes normal service without discarding diagnostics

`PVR_CCB_RETIRED` refuses new queue I/O while still letting callers read already-collected return results. Any unresolved token fails because retirement forbids further polling. `pvr_gpu_control_retire` retires the queue and stops control polling. If a later hardware idle check, register access, or platform isolation fails, `pvr_gpu_stop_poll` aborts control to `FAILED` so diagnostics reflect the fault.

Any callback error (`PVR_GPU_STOP_IO`), clock regression (`PVR_GPU_STOP_CLOCK`), deadline expiry (`PVR_GPU_STOP_TIMEOUT`), unexpected control state (`PVR_GPU_STOP_CONTROL`), or bad command status (`PVR_GPU_STOP_COMMAND`) latches `PVR_GPU_STOP_FAILED`, records the breadcrumb failure site and last read value (`s->last_read`), halts callbacks, and retains all backing memory. If `isolate` or `isolate_poll` succeeds after the deadline has already passed, the controller records `isolation_observed = 1`, latches `FAILED`, and retains resources because the deadline expired.

## The stop without the firmware's acknowledgements

`pvr_gpu_stop_init_unacknowledged` implements the hard-reset teardown used by GPU recovery (analogous to upstream `pvr_power_reset` with `hard_reset`, `pvr_power.c:496–531`). It is admitted only when both control and the KCCB are already latched `FAILED` (so no command can follow), starting from either `NEW` or a `FAILED` stop that failed before power-off acknowledgement, hardware steps, and isolation.

This path enters `PVR_GPU_STOP_REGISTERS` directly, runs the same 14 interrupt-ack, idle-poll, and DM-association steps, and then appends two recovery steps matching upstream `pvr_fw_stop` (`pvr_fw_startstop.c:315–320`) and vendor `RGXResetSequence`.

1. Write the 64-bit full soft-reset mask (`0xffeffffffffffc3d` for the pinned firmware) to `SOFT_RESET` (`0x100`) to halt the firmware processor and every GPU unit.
2. Perform one completed 64-bit read of `SOFT_RESET` (`0x100`, mask `0`, value `0`) to fence the write through the System-on-Chip Interface (SOCIF) pipeline before platform OFF ([recovery reset readback](designs/gpu-recovery-reset-readback.md)).

Without firmware acknowledgements, the idle polls provide the evidence that no GPU memory transaction is active at the moment of the read, and the soft reset closes the window before power-off. If any idle poll fails to match before the deadline, the stop fails before reset and isolation, and the GPU remains powered until board reset or power removal.

## Verification, footprint, and retained evidence

The standalone host shutdown suite (118 retained failure cases and upstream sequence diffing) was retired from the active suite, and its recorded outputs live in `~/.cache/sunstoneos/evidence/gpu-stop-20261025/` (with the earlier upstream trace in `gpu-stop-20261016/`) and [gpu-stop.jsonl](evidence/gpu-stop.jsonl). Active native tests (`checks/gpu-queue.py`, `checks/event-gpu-nospin.py`, and `checks/os-gpu-quiesce.py`) and board runs (`gpu-firmware-stop-set23`, `gpu-lifecycle`, `gpu-owner-events.jsonl`, and `gpu.jsonl`) exercise both acknowledged healthy stop and unacknowledged recovery stop on hardware.

In the earlier standalone AArch64 Clang 21 measurement (`-mstrict-align -ffreestanding`), `pvr_gpu_stop.c` occupied `2,876` bytes of text and read-only data with zero writable static data, and individual stack frames of `1,904` bytes for initialization, `176` bytes for polling, and `32` bytes for the clock helper. Total stack budgeting must include nested firmware decoding, control, queue, and platform callbacks.
