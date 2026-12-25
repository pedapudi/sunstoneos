# Bounded GPU firmware startup

The native GPU startup controller (`drivers/gpu/pvr_gpu_start.c`, `include/pvr_gpu_start.h`) executes the 29-step MIPS firmware boot sequence through platform callbacks and waits for the firmware's `firmware_started` flag to become `1`. It is **implemented and board-demonstrated** inside the integrated OS GPU service (`platform/a733/gpu_backend.c`), booting the pinned firmware on the A733 across compute, Vulkan replay, live Vulkan, and lifecycle board runs ([GPU status](status/gpu.md), [firmware-start design](designs/gpu-firmware-start.md)).

Readers should be familiar with memory-mapped I/O (MMIO), CPU cache maintenance, and device reset sequencing. The API separates offline plan construction (`pvr_gpu_start_init`), starting an absolute deadline (`pvr_gpu_start_begin`), and bounded stepping (`pvr_gpu_start_poll`). One privileged FreeRTOS worker task serializes all calls. Power, clocks, core identity (`36.56.104.183`), firmware memory preparation, and watchdog protection are prerequisites established by the backend before calling `pvr_gpu_start_begin`.

In the integrated OS (`SUNSTONE_A733_OS`), the controller uses [nonspinning owner waits](designs/gpu-owner-events.md). Each `3 µs` delay persists a `4 µs` earliest timestamp (`struct a733_gpu_wait`) to account for whole-microsecond clock rounding, and each readiness check samples once and returns `PVR_GPU_START_AGAIN` with a `50 µs` retry timer (`A733_GPU_OBSERVE_US`). The service worker releases its transport lock before sleeping. Non-OS diagnostic builds retain bounded in-call waits (`A733_GPU_SPIN_US` = `50 µs`, yielding if the clock stalls for `1,024` consecutive samples).

## Firmware features determine reset and cache setup

`pvr_gpu_start_init` revalidates the pinned A733 firmware container (`pvr_fw_requirements`) and decodes its device-information feature block in Application Binary Interface (ABI) order. The supported profile requires one cluster, 36-bit physical addressing, 40-bit virtual addressing, a 16 KiB system-level cache (SLC), and the address-zero workaround required by the MIPS wrapper. Missing parameters, unknown feature bits, invalid counts, or unsupported profile values are refused. The build and OS image verify the firmware SHA-256 hash separately, and the backend verifies physical device identity before boot.

Feature bits select the `SOFT_RESET` mask (`0xffeffffffffffc3d` when `pbe2_in_xe` bit 32 is set, else `0x00e7fffffffffc3d`) and whether `SYS_BUS_SECURE` (`0xa100`) is cleared (feature bit 48). SLC setup (`SLC_CTRL_MISC`, `0x3800`) preserves the existing hazard-check bit (bit 1), selects the reference address hash (`0x200000`), bypasses the burst combiner (bit 0) when the cache-line size is under 1,024 bits, and applies the lazy-writeback workaround (bit 24) only when erratum 11 is present without GPU multicore support.

The controller validates and copies the 11-write MIPS wrapper plan prepared by [MIPS preparation](gpu-mips.md), checking register offsets, access widths, fixed values, remap alignment, 36-bit physical address limits, and agreement between the two boot-code remaps (`0x820` and `0x860`). Complete physical allocation and page-table checks remain the responsibility of firmware preparation and the backend.

`pvr_gpu_start_init` performs no I/O, leaves controller state untouched on refusal, and stores a self-contained step table so later polling borrows neither the firmware buffer nor the wrapper plan struct.

## Startup publishes memory before releasing the firmware processor

For the pinned A733 firmware, the controller builds an exact 29-step plan.

1. Call `publish` to clean write-back firmware code, data, page tables, and initialization structures to memory (the native backend also writes the initial timer-correlation record and applies `SMC0 +0xb0 = 2` and `drm_ctrl = 0` inside `publish`). Read the 32-bit `firmware_started` word at system-init offset 352 and require it to be `0` (`PVR_GPU_START_STALE` if already set, `PVR_GPU_START_BAD_FLAG` if greater than `1`).
2. Write `0` to `SYS_BUS_SECURE` (`0xa100`, 32-bit) and read it back as a fence.
3. Write three `SOFT_RESET` (`0x100`, 64-bit, split into two ordered 32-bit accesses by the native backend) stages with a readback fence after each, namely full mask, Rascal and Dust blocks released (`mask ^ 0x000001f8e0000000`), and only GARTEN (the firmware processor's memory wrapper) held (`1 << 32`). Because the vendor driver never writes `SOFT_RESET2` (`0x108`) on this core, SunstoneOS omits `SOFT_RESET2` ([firmware-start design](designs/gpu-firmware-start.md)).
4. Read `SLC_CTRL_MISC` (`0x3800`, 32-bit) to preserve bit 1, write the updated value, apply all 11 prepared MIPS wrapper writes, and write `0x8882af00` to `AXI_ACE_LITE_CONFIGURATION` (`0x38c0`, 64-bit).
5. Wait at least `3 µs`, write `0` to `SOFT_RESET` (`0x100`) to release the firmware processor, read `SOFT_RESET` back, and wait at least another `3 µs`.
6. Poll the 32-bit `firmware_started` word until it becomes `1` (entering `PVR_GPU_START_BOOTED`) or the absolute deadline expires.

Because the A733 GPU uses a MIPS firmware core, startup skips GPU Bus Interface (BIF) setup. [GPU workload page tables](gpu-vm.md) remain separate from the MIPS firmware page table. Firmware command queues are formatted before startup, and host command submission begins only after boot completes and [firmware control](gpu-control.md) checks compatibility and health.

## Each poll performs at most one device operation

Platform callbacks (`struct pvr_gpu_start_ops`) provide ordered 32-bit and 64-bit register access, a monotonic microsecond clock, memory publication, and an acquired read of `firmware_started`. Writes must complete before their callback returns, readbacks must fence preceding writes, and shared-memory maintenance must never overwrite firmware-owned bytes with stale CPU cache lines.

Each `pvr_gpu_start_poll` call performs at most one register access, publication, delay boundary check, or readiness sample. The single absolute deadline covers the entire startup. Clock regression (`PVR_GPU_START_CLOCK`), callback failure (`PVR_GPU_START_IO`), stale readiness (`PVR_GPU_START_STALE`), an invalid readiness value (`PVR_GPU_START_BAD_FLAG`), cancellation (`PVR_GPU_START_CANCELLED`), or timeout (`PVR_GPU_START_TIMEOUT`) latches `PVR_GPU_START_FAILED` together with the current step index. A post-read clock check rejects readiness observed after the deadline.

Once failed, the controller makes no further callbacks, never retries, and releases no memory. Because a failed write may have reached the GPU, the service retains all allocations and diagnostics until an independent shutdown or recovery procedure proves the device is stopped. `pvr_gpu_start_cancel` latches cancellation in software without stopping hardware. Reaching `PVR_GPU_START_BOOTED` proves only that `firmware_started` reached `1`. Compatibility checks, health checks, job execution, and shutdown are separate layers.

## Verification, footprint, and retained evidence

The standalone host controller test suite (covering 29-step execution, 36 retained faults, 40 atomic input refusals, stalled-clock handling, and reference trace comparison against upstream Linux omitting six `SOFT_RESET2` accesses) has been removed from the active suite, and its recorded results remain in [gpu-start.jsonl](evidence/gpu-start.jsonl). On hardware, the 29-step startup runs on every OS GPU boot and reached `firmware_started == 1` within `669 µs` in the first-job measurement ([gpu-first-job.jsonl](evidence/gpu-first-job.jsonl), `gpu-first-job-set29`).

Compiled with Clang 21 for AArch64 (`-mstrict-align -ffreestanding`), the earlier standalone measurement recorded `3,724` bytes of text and read-only data, zero writable static data, and individual stack frames of `2,080` bytes for `pvr_gpu_start_init`, `96` bytes for `pvr_gpu_start_poll`, and `32` bytes each for `pvr_gpu_start_begin` and the clock helper. Callers must budget additionally for nested firmware-plan decoding and platform callbacks.
