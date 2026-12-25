# GPU translation-cache invalidation waits for firmware completion

The GPU Memory Management Unit (MMU) cache invalidation module (`drivers/gpu/pvr_gpu_flush.c`, `include/pvr_gpu_flush.h`) publishes updated page-table entries, submits a firmware `MMUCACHE` command (type `102`), and waits for firmware completion. It is **implemented, host-tested (`checks/pvr-gpu-flush.py`), and board-demonstrated** inside the FreeRTOS GPU service (`pvr_gpu_service_mmu_flush` in `drivers/gpu/pvr_gpu_service.c`), running on every GPU open, replay build/release, Vulkan VM map/unmap, and dynamic firmware-heap update ([GPU status](status/gpu.md)).

Readers should be familiar with virtual memory page tables and Translation Lookaside Buffers (TLBs). This module runs beside [firmware control](gpu-control.md) and the [command transport](gpu-queues.md) to keep GPU hardware page walkers coherent with [GPU workload page tables](gpu-vm.md) and the firmware MIPS page table.

## Publish each mapping-change batch before submitting its command

`pvr_gpu_flush_init()` takes the highest modified translation level (`PVR_GPU_FLUSH_LEAF`, `PVR_GPU_FLUSH_DIRECTORY`, or `PVR_GPU_FLUSH_CATALOGUE`) and an absolute microsecond deadline without performing I/O. It encodes the 88-byte Kernel Command Control Buffer (KCCB) command (`0x04000018 | ((1u << (level + 1)) - 1u)` at byte 8) targeting the uncached `PVR_FW_MMU_SYNC` address from [firmware initialization](gpu-fw-state.md).

- **`PVR_GPU_FLUSH_LEAF`** invalidates leaf page-table caches and TLBs.
- **`PVR_GPU_FLUSH_DIRECTORY`** also invalidates page-directory caches.
- **`PVR_GPU_FLUSH_CATALOGUE`** additionally invalidates root page-catalogue caches (used by `pvr_gpu_service_mmu_flush`).

Every level sets the interrupt-request bit (`0x04000000`) so firmware raises an interrupt upon completion. On the first poll, `ops.publish` executes the required CPU cache clean and barriers so updated page-table bytes reach memory visible to the GPU walkers. Subsequent polls submit the command once KCCB space is free (servicing up to four firmware events while waiting, without re-running `publish` or ever resubmitting a published command).

Following upstream `pvr_mmu_flush_exec()`, the command sets the sync update value to `0`, matching the sync word's initial value, so reading `PVR_FW_MMU_SYNC` never proves completion. `pvr_gpu_flush_poll()` checks completion in one of two modes matching [firmware control](gpu-control.md).

- **Executed-count mode (used on the A733).** When `control->executed` is registered, the poll samples `kccb_cmds_executed` before submission, waits for `pvr_ccb_settle()` to confirm the KCCB read offset passed the command with return word `0` or `1`, and waits for `kccb_cmds_executed` to advance. This handles the pinned open firmware leaving the return word at `0` for `MMUCACHE`.
- **Return-slot mode.** Without `control->executed`, the poll calls `pvr_ccb_collect()` and requires a return word of `1` (executed, with no cleanup-busy or poll-failure bits).

## The owner prevents concurrent mapping use and retains uncertain memory

The single privileged GPU service worker serializes table edits, invalidation, firmware control, and job admission. Before modifying or removing active mappings, the owner must prevent GPU jobs from referencing affected ranges, keep page tables frozen between `pvr_gpu_flush_init()` and `PVR_GPU_FLUSH_COMPLETE`, and retain backing memory until invalidation completes (see `a733_gpu_space_unmap_begin` / `_end` in [Vulkan on the board](designs/gpu-vulkan-on-board.md)).

Each waiting poll services up to four firmware events and one KCCB return scan, checks monotonic time against `pvr_gpu_flush`, `pvr_gpu_control`, and `pvr_ccb`, and verifies that the queue remains `ACTIVE` in the same epoch. Any callback failure (`PVR_GPU_FLUSH_IO`), backward clock (`PVR_GPU_FLUSH_CLOCK`), expiry (`PVR_GPU_FLUSH_TIMEOUT`), control/epoch change (`PVR_GPU_FLUSH_CONTROL`), or command error (`PVR_GPU_FLUSH_COMMAND`) records `failed_phase`, `failed_line`, and a breadcrumb (`PVR_GPU_CRUMB_FLUSH`), aborts control and the KCCB, and retains all backing until independent isolation.

Completing `MMUCACHE` invalidates GPU address-translation caches only. It does not wait for GPU shader jobs, clean GPU data caches, or isolate a faulted GPU.

## Focused checks exercise the integrated protocol

The [sanitizer check](../checks/pvr-gpu-flush.c) links `pvr_gpu_flush.c`, `pvr_gpu_control.c`, `pvr_ccb.c`, and `pvr_fw_state.c` against a model that separates CPU table bytes, published table bytes, and cached translations. It verifies that `publish` always precedes KCCB submission, that queue progress alone cannot signal completion, and passes 44 retained-failure cases plus a nested-controller clock-regression check across all three levels, queue wrap, bounded event service, late publication, epoch changes, and failed writes that take effect before returning failure.

The [reference comparison](../tools/pvr-gpu-flush-reference.py) compiles upstream `pvr_mmu_flush_exec()` from pinned revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` ([pvr_mmu.c](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination/pvr_mmu.c)) and verifies that all 88 command bytes match for every flush level. Run the full host check with [checks/pvr-gpu-flush.py](../checks/pvr-gpu-flush.py).

```sh
python3 checks/pvr-gpu-flush.py --output ~/.cache/sunstoneos/build/gpu-flush \
  --sources ~/.cache/sunstoneos/sources/gpu/board-2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/imagination
```

In the standalone Clang 21 AArch64 build (`-mstrict-align -ffreestanding`), `pvr_gpu_flush.c` measured `1,304` bytes of text and read-only data with zero writable static data, a `128`-byte init frame, and a `64`-byte poll frame before callees. Historical baseline evidence is preserved under `~/.cache/sunstoneos/evidence/gpu-flush-20261016/`. On hardware, `pvr_gpu_service_mmu_flush` executes on every OS GPU open, replay, and Vulkan submission ([GPU status](status/gpu.md)).
