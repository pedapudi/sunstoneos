# Native NPU CPU operations

The native Neural Processing Unit (NPU) adapter is implemented, passes its
FreeRTOS QEMU check (`npu-native-model`), and is linked into the integrated OS
image ([`cmake/sunstone-os-core.cmake`](../cmake/sunstone-os-core.cmake))
running on both boards ([NPU status](status/npu.md)). It supplies AArch64
address translation, cache maintenance, ordered Memory-Mapped I/O (MMIO),
microsecond timekeeping, and memory-publication callbacks for the
[controller core](npu-controller.md).

The [interface](../include/a733_npu_native.h) embeds the
[memory policy](npu-memory.md), the register page base and physical address,
and a fatal-error handler. The [implementation](../platform/a733/npu_native.c)
uses the shared [AArch64 device memory operations](../arch/aarch64/device_memory.c)
also used by the [DMA adapter](dma-memory.md).

## Initialization checks resources without peripheral access

`a733_npu_native_init` accepts the adapter structure, one 4 KiB-aligned
register mapping (CPU and physical bases), a page-table arena, a buffer array,
a fatal callback, and the caller-owned backing table (`tables`, `table_bytes`)
forwarded to `a733_npu_memory_init`. Initialization verifies that the register
page, RAM buffers, table arena, and adapter state are mutually disjoint, checks
cache geometry (`aarch64_device_cache_stride`), verifies stage-1 CPU read and
write translation of the 4 KiB register page against `Device-nGnRnE` or
`Device-nGnRE` attributes, and initializes the NPU memory policy and page
tables. It performs no NPU register access, and refusal leaves the adapter and
table arena unchanged.

All calls require Exception Level 1 (EL1), enabled CPU translation and data
caches, stable stage-1 mappings, and exclusive ownership of the reserved
buffers. Stage-2 translation and bus address remapping are unsupported. The
[FreeRTOS service](npu-service.md) serializes all operations and retains
buffers through controller close or external fault recovery.

## Shared CPU operations preserve cache ownership

The shared translation routine executes `AT S1E1R` or `AT S1E1W` with
asynchronous exceptions masked and restores both `PAR_EL1` and interrupt masks.
It requires enabled MMU and data caches and a supported cache writeback granule
of at most 64 bytes so that 64-byte-aligned buffers own complete cache lines.
Cache maintenance issues `DC CVAC`, `DC CIVAC`, or `DC IVAC` to the Point of
Coherency (PoC), bracketed by `DSB SY`. See the [DMA record](dma-memory.md) for
architectural details.

Publication and completion delegate validation and per-role cache maintenance
to [`a733_npu_memory.c`](../drivers/npu/a733_npu_memory.c).

Because the OS stage-1 register mapping is checked once at initialization and
does not change afterward, each register access verifies `ready(n)`, 4-byte
alignment, and `offset < 4096`. `read32` uses `a733_mmio_read32_dmb_oshld_after`,
and `write32` uses `a733_mmio_write32_dmb_oshst_before` followed by
`a733_mmio_dsb_sy()`. Any invalid register, cache, or memory call sets
`n->failed = 1`, latches `A733_NPU_MEMORY_FAULT`, and refuses all further
accesses. Failures in `barrier`, `microseconds`, or `delay` (which have no
error return value) invoke the caller's fatal handler and trap if it returns.

Note that `npu_native.c` does not check the startup register window
(`a733_npu_startup_window_open`). In the OS image,
[`drivers/npu/a733_npu_runtime.c`](../drivers/npu/a733_npu_runtime.c) wraps
these operations with the window check and startup sequencing.

## Counter conversion provides bounded software deadlines

`microseconds` reads the physical counter `CNTPCT_EL0` after an `ISB` and
converts ticks using the stateless helper in
[`include/a733_counter_time.h`](../include/a733_counter_time.h), matching the
OS deadline clock. Because the conversion stores no mutable state, the NPU
worker and client tasks can read timestamps concurrently on any core sharing
the 24 MHz counter domain.

`delay` accepts durations up to 1,000 µs and calls the fatal handler for larger
values. In OS builds (`SUNSTONE_A733_OS`), it waits until `start + us + 1`
using `sunstone_deadline_wait_until`, sleeping cleanly on the compare timer. In
standalone and QEMU builds, it yields in a loop bounded by 1,048,576 counter
samples so a stopped counter triggers the fatal handler instead of hanging.
Because a synchronous bus stall can still freeze CPU execution, board runs
remain protected by the hardware watchdog.

## Focused evidence and QEMU reproduction

[`checks/npu-native.c`](../checks/npu-native.c) runs under FreeRTOS in QEMU as
target `npu-native-model`. Two EL1 tasks execute four serialized rounds each,
exercising native publication, completion invalidation, counter delays,
translation faults, guard pages, and preservation of interrupt masks and
`PAR_EL1`. Initialization checks refuse ordinary RAM as registers, mismatched
physical backing, and read-only destinations without mutating the adapter or
arena. Register reads and writes target the emulated PL011 UART Device page
(without sending NPU commands to it), and an out-of-range offset verifies fault
latching and fatal-handler invocation.

QEMU emulates no A733 NPU hardware, so physical noncoherent DMA visibility,
multicore cache coherence, cancellation, and MMU recovery are validated on the
boards ([NPU status](status/npu.md)) and in the separate host memory model
([npu-memory.md](npu-memory.md)).

Reproduce the QEMU emulator check after configuring the build as described in
[build.md](build.md).

```sh
cmake --build ~/.cache/sunstoneos/build/qemu-virt --target npu-native-model
timeout 10s ~/.cache/sunstoneos/host/usr/bin/qemu-system-aarch64 \
  -machine virt,gic-version=3,secure=off,virtualization=off \
  -cpu cortex-a55 -smp 1 -m 128M -nographic -monitor none \
  -semihosting-config enable=on,target=native \
  -kernel ~/.cache/sunstoneos/build/qemu-virt/npu-native-model.elf
```

The emulator exits with status 0 and prints `PASS NPU native:`. Historical
fixture measurements are archived under
`~/.cache/sunstoneos/evidence/npu-native-20261016/`.

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/npu-native.md#L119-L124)
