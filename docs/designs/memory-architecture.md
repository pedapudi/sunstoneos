# Design — device memory pools, SMP concurrency and cache maintenance

**Status** — Stage 1 (local pool checks, serialized `device_memory_pool.c` ledger, lock-free `describe`, class alignment and clean watermark) is implemented and verified in QEMU and on the host (`memory-architecture-stage1-host-qemu` in [memory-architecture.jsonl](../evidence/memory-architecture.jsonl)). For integrated OS images, the [unified memory ledger](unified-memory.md) superseded static stage-2/3 fixed classes (`gpu`, `npu`), and [ledger-nc.md](ledger-nc.md) qualified dynamic non-cacheable chunk conversion on port 3-1 (`1797183530912073036-38c97390`). Standalone board cycle counts and locked `set_state` remain open.

See [memory-protection.md](../memory-protection.md) for the EL1 memory map, [device-memory-capacity.md](../device-memory-capacity.md) for `device_memory_pool.c` mechanics and boot preparation, and [memory-reservations.md](../memory-reservations.md) for linker placement. This design records the Symmetric Multiprocessing (SMP) concurrency, cache-maintenance and barrier rules for typed pools alongside QEMU measurements.

## Concurrency and barrier rules

- **Critical section.** In SMP builds (`ARM_CR82`), `taskENTER_CRITICAL()` raises the Generic Interrupt Controller (GIC) priority mask via supervisor call (`SVC`) and acquires kernel task and interrupt service routine (ISR) spinlocks across all cores, nesting via a per-core count. Native builds require `FreeRTOS.h` unless a one-thread fixture sets `DEVICE_MEMORY_POOL_SINGLE_THREAD`. Interrupt handlers never call the pool ledger.
- **Holder state writes.** Holders currently switch `CPU` / `DEVICE` / `RETAINED` by writing `device_memory_lookup()->state` under their own service lock. `describe` reads `state` atomically, relying on Clang emitting aligned 32-bit `STR` instructions until holders migrate to a locked `set_state` with a transition table.
- **Cache maintenance on transitions.** Non-cacheable (`NC`) owners issue an outer-shareable store barrier (`DMB OSHST`) before a doorbell and a load barrier (`DMB OSHLD`) after completion. Write-back (`WB`) owners clean declared write sets on CPU-to-device handoff, run `DMB OSHLD` then `aarch64_device_cache(CLEAN_INVALIDATE)` on device-to-CPU handoff, and run no maintenance on device-to-device handoff.
- **Task migration during maintenance.** Maintenance runs with interrupts unmasked. Because `DSB` completes only maintenance issued on the executing core, migration between the `DC` loop and trailing `DSB SY` relies on a `DSB` in the context-switch path (`patches/freertos-smp-asm.patch`). `aarch64_device_cache()` also keeps its leading `DSB SY` to order maintenance after spinlock acquisition.
- **Cold-entry precondition.** Non-secure cache maintenance cannot evict dirty Secure lines left by `boot0` or a launcher before EL3 entry, making the [cold-entry experiment](../cold-entry.md) a precondition for physical pool qualification.

## Qualified figures

Measured in QEMU (`-icount shift=0` and execution traces) and host replays (`memory-architecture-stage1-host-qemu` in [memory-architecture.jsonl](../evidence/memory-architecture.jsonl)). Board cycle counts remain provisional until measured on hardware.

| Metric | Figure |
| --- | --- |
| Local pool boot check (`AT`) | 1,024 (2 MiB) or 1,536 (large NPU graph) per page, or 2–3 with 2 MiB stride |
| Critical-section hold (QEMU SMP) | Acquire 14,206 instructions (31 occupied slots, ~29 µs at 494 MHz), release 31, retain 24 |
| Critical-section pair overhead | 485 instructions, 5 `SVC`, 27 `DSB`, 7 `ISB`, 8–9 `DMB` |
| Local getter after preparation | 5 instructions, 1 load-acquire, 0 barriers |
| `describe`, xHCI read, camera check | 92, 413, 123 instructions with 1, 2, 1 `DMB` and 0 `SVC`/`DSB`/`ISB` |
| Bytes cleaned on first use in `dma32` replay | 0, except alignment gaps below watermark (77,824 B GPU, 1,048,576 B high-profile H.264) |

Host and QEMU fixtures covering these figures are `checks/device-memory-capacity.py`, `checks/memory-reservations.py`, `checks/memory-architecture-smp.py` (200,000 release/retain and 100,000 concurrent describe/reuse rounds on two QEMU Cortex-A55 cores) and `checks/cached-device-reservations.py`.

## Open work

1. **Locked `set_state` and unified zero-clean acquire.** Replace direct `device_memory_lookup()->state` writes with a locked transition table and unify the three consumers that still zero and clean fresh extents manually.
2. **Cold-entry dirty-line check.** Complete the launcher dirty-line check in [cold-entry.md](../cold-entry.md) as a precondition for standalone pool qualification.
3. **`apps/gpu-finite` exit clean.** Derive its clean range from actual lease extents, replacing the hard-coded `0x4800_0000`–`0x4808_6000` span.
4. **USB ledger-NC empty-port run.** Complete the pending empty-port board run for USB non-cacheable ledger backing ([ledger-nc.md](ledger-nc.md)).
5. **Board cycle counts.** Measure critical-section, `describe`, xHCI read and 64 KiB / 1 GiB cache-clean cycle counts on Cortex-A55 and Cortex-A76 cores (`memory-architecture-board-*` predictions in [memory-architecture.jsonl](../evidence/memory-architecture.jsonl)). Interrupt-handler callers, pool-private locks, removing the leading `DSB SY` (`docs/shared-helpers.md`) and multi-core zeroing stay deferred until a measured bottleneck requires them.
