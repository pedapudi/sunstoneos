# Native GPU firmware memory operations

The [A733 firmware-memory adapter](../platform/a733/gpu_memory.c) connects the
GPU lifecycle service to AArch64 address translation checks, cache maintenance,
shared-memory accesses, and memory barriers. It is linked into the integrated
OS image (`SUNSTONE_A733_OS` with `SUNSTONE_GPU=ON`), where board runs
exercise firmware publication, runtime shared-memory exchanges, live clock
updates, and reclamation across reopen cycles. The `gpu-memory-model` target
also exercises the adapter in a two-core FreeRTOS QEMU model.
[GPU status](status/gpu.md)

The [interface](../include/a733_gpu_memory.h) manages three cached firmware
allocations (code, private data, and the MIPS page table) plus the nineteen
uncached firmware control resources. Initialization (`a733_gpu_memory_init`)
copies those descriptors and validates CPU-to-physical translation, read and
write permissions, 4 KiB alignment, physical page uniqueness, valid 36-bit
physical addresses outside the reserved MIPS boot window (`0x1fc00000` to
`0x1fc04000`), and CPU range disjointness. Initialization allocates no memory
and touches no GPU registers. The platform reserves the underlying RAM (in the
OS image, through `platform/a733/gpu_reserved.c` and the OS memory ledger) and
prevents other users or mismatched aliases from mapping the same physical
pages. Address translation checks alone cannot prove allocator ownership or
the absence of another virtual alias.

## Shared records remain uncached throughout the firmware lifetime

The three firmware allocations (code, private data, and MIPS page tables) use
Normal Write-Back, Inner-Shareable CPU mappings with Memory Attribute
Indirection Register (MAIR) byte `0xff`. All nineteen shared control resources
use Normal Non-Cacheable mappings with MAIR byte `0x44` and either inner or
outer shareability. In the
[Arm Architecture Reference Manual](https://documentation-service.arm.com/static/62c410c8b334256d9ea8dffb),
each `0x4` nibble marks the corresponding inner or outer cacheability attribute
as Non-Cacheable.

Shared firmware control structures place CPU-written fields and
firmware-written fields inside the same 64-byte cache line. If the CPU mapped
those pages as write-back cached, cleaning a dirty line could overwrite an
update the firmware just wrote, and invalidating the line could discard an
unpublished CPU write. Using Normal Non-Cacheable mappings eliminates that
false sharing. No cacheable CPU alias may exist for those nineteen resource
pages. Application compute and graphics buffers follow separate cache rules
described in [docs/designs/gpu-slc-coherence.md](designs/gpu-slc-coherence.md).

Every GPU Normal-memory owner enforces the same mapping policy through
[include/a733_gpu_mapping.h](../include/a733_gpu_mapping.h). The virtual page
must translate to the expected physical page with the required MAIR attribute,
Non-Cacheable pages may be inner or outer shareable, and cached pages must be
inner shareable. Before each shared access, the adapter rechecks every touched
page's read translation (and its write translation for writes). Initialization,
publication, and reclamation check both read and write translations of every
page. If a page mapping changes after initialization, the next affected access
refuses and latches failure.

Four-byte queue and control accesses use a single aligned 32-bit load or store,
while larger reads use volatile byte loads. Full-system Data Synchronization
Barriers (`DSB SY`) order publication, completion, and acquisition. The
callbacks cover the five queue regions plus the 32-bit firmware-started word
(`PVR_FW_SYSTEM_INIT + 352`), the 64-byte compatibility record
(`PVR_FW_OS_INIT + 40`), the power-sync word (`PVR_FW_POWER_SYNC + 0`), the
firmware power-state word (`PVR_FW_SYSTEM_DATA + 8`), the executed kernel
command count (`PVR_FW_OS_DATA + 568`), and live clock plus timer-correlation
publication (`a733_gpu_memory_clock`, which updates `PVR_FW_RUNTIME_CONFIG + 12`
and a 40-byte correlation entry in `PVR_FW_UTILIZATION` before advancing the
sequence word at offset `10240`).

While the adapter is in `OFFLINE`, queue formatting may write anywhere inside
the five queue regions. Once `PUBLISHED`, writes through `a733_gpu_memory_write`
are restricted to four legal host operations.

- Advancing the 4-byte host producer cursor at `PVR_CCB_HOST_CONTROL + 0`.
- Writing a complete 88-byte command aligned to an 88-byte slot in `PVR_CCB_HOST_COMMANDS`.
- Clearing a 4-byte return word to zero in `PVR_CCB_RETURNS`.
- Advancing the 4-byte event consumer cursor at `PVR_CCB_FIRMWARE_CONTROL + 128`.

These bounds checks enforce transport write rules without validating command
payload semantics.

## Publication and reclamation bracket device ownership

While `OFFLINE`, the service builds firmware code, private data, MIPS page
tables, initialization records, and queue metadata. Calling
`a733_gpu_memory_publish` rechecks every mapping, cleans and invalidates all
three cached firmware allocations to the Point of Coherency (`DC CIVAC` via
`aarch64_device_cache`), executes `DSB SY`, and enters `PUBLISHED`. The CPU
must not access the three cached firmware buffers while the adapter is
`PUBLISHED`. Shared control resources remain accessible through the uncached
callbacks.

After platform shutdown establishes that the GPU is powered off and cannot
issue new memory transactions (either through healthy firmware power-off or
through the reviewed unacknowledged reset and power-off sequence), the backend
calls `a733_gpu_memory_reclaim`. Reclamation rechecks all mappings, invalidates
the three cached firmware buffers (`DC IVAC`), executes `DSB SY`, and returns
the adapter to `OFFLINE` so a subsequent `OPEN` can re-prepare them.
Reclamation itself does not prove hardware isolation.

Any invalid argument, changed page mapping, or cache-maintenance failure
latches `A733_GPU_MEMORY_FAILED` and retains all backing buffers. Subsequent
calls fail immediately without touching memory or running translation
instructions, and a failed instance cannot be reclaimed through this API.

## Verification scope

In the OS image, board runs on ports 3-1 and 3-3 exercise this adapter across
ten consecutive open/close cycles, live operating-point clock updates, and
timeout recovery restarts. See [GPU status](status/gpu.md).

In addition, the `gpu-memory-model` CMake target (`cmake/gpu.cmake`) builds
[checks/pvr-gpu-service.c](../checks/pvr-gpu-service.c) with
`SUNSTONE_GPU_NATIVE_MEMORY=1`, linking the real `gpu_memory.c` adapter and
AArch64 translation and cache instructions on a two-core QEMU model whose
patched platform reserves uncached RAM before enabling the MMU. Register and
firmware responses in that target remain software-modeled. Build the target
with the pinned firmware configured.

```sh
cmake --build ~/.cache/sunstoneos/build/qemu-virt --target gpu-memory-model -j 8
```

Historical QEMU logs, stack reports, and executable hashes from the initial
native-memory qualification (including the read-only permission fault test and
core-migration reopen test) are archived under
`~/.cache/sunstoneos/evidence/gpu-memory-20261016/`. Physical fault containment
when GPU DMA remains in flight during an unacknowledged hang remains open.

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/gpu-memory.md#L96-L101)
