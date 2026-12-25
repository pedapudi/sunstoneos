# Linker-owned device memory reservations

**Status** — Implemented and host-tested (`checks/memory-reservations.py`). Integrated OS images take device memory from the [unified memory ledger](designs/unified-memory.md), while standalone and single-core images reserve static pools inside `0x4100_0000`–`0x41ef_ffff`. Physical RAM coherence and device completion for standalone pools require per-device board qualification.

This page covers how the linker places optional static write-back and non-cacheable pools. Pool allocator mechanics, locking, lock-free `describe`, clean watermarks and boot translation checks are specified in [device memory pools](device-memory-capacity.md). Eight-core cached image rules live in [cached device reservations](cached-device-reservations.md).

## Linker placement and bounds

In [apps/os/link.ld](../apps/os/link.ld), `.device_pool` (write-back) and `.uncached_pool` (Normal non-cacheable) are `NOLOAD` sections that add zero upload bytes and reserve zero memory when unsized.

- **Write-back pool (`__device_pool_size`).** Set in 4 KiB multiples (for example, `-Wl,--defsym=__device_pool_size=65536`). The linker places one `device_memory_allocation` record per backing page directly before the 4 KiB-aligned backing span, after `.bss` and `.heap` and below `0x41f0_0000` (or below `0x41c0_0000` when `.uncached_pool` is present). Acquisition returns uninitialized bytes, so the CPU must initialize every byte before device submission and maintain caches over the full page-rounded extent.
- **Non-cacheable pool (`__uncached_pool_size`).** When nonzero, must equal exactly `2097152` (one complete 2 MiB level-2 block at `0x41c0_0000`–`0x41e0_0000`) so cached and uncached aliases never share a block.
- **Large NPU graph exception (`SUNSTONE_NPU_LARGE_GRAPH`).** Reserves the fixed interval `0x4160_0000`–`0x41a0_0000` (4 MiB) for the retained single-core IRQ NPU runtime (`include/a733_device_memory_layout.h`), verified by both EL3 table preparation and the EL1 allocator.
- **Exclusions.** Linker assertions keep pools outside code, driver state, page tables, monitor state (`0x4200_0000`–`0x421f_ffff`), exception stacks, heap, models (`0x4300_0000`+), recorded inputs (`0x4400_0000`) and the recognition arena (`0x4600_0000`). Link-time placement does not prove that remote processors or inherited firmware have stopped touching DRAM, so callers must still exclude remote writers before device use.

The native preparation functions (`platform/a733/memory_reservations.c`, `platform/a733/memory_uncached.c`) verify identity translations at boot before publishing pool pointers ([boot preparation](device-memory-capacity.md#boot-preparation-checks-one-translation-per-2-mib-block)). In integrated OS images, DMA0 copy and I2S0 buffers come from the unified ledger ([DMA reference](dma.md)).

## Focused host checks

Run `checks/memory-reservations.py` (accepting `--mode host`, `native`, `link`, `capacity` or `all` into a fresh output directory) to exercise the allocator under sanitizers, verify local preparation translation counts and refusal latching, compile the native AArch64 objects and confirm that an unsized pool leaves baseline ELF sections and symbol addresses unchanged.

```sh
~/.cache/sunstoneos/venv/bin/python checks/memory-reservations.py \
  --mode all --output ~/.cache/sunstoneos/evidence/memory-reservations-local
```
