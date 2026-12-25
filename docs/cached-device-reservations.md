# Cached eight-core device reservations

**Status** — Implemented and verified on eight QEMU CPUs (`checks/cached-device-reservations.py`). Integrated OS images take device memory from the [unified memory ledger](designs/unified-memory.md), while cached diagnostic images may link optional local pools inside `0x4100_0000`–`0x41ef_ffff`.

An image can reserve optional write-back and non-cacheable device pools inside OS RAM ([memory reservations](memory-reservations.md)). In [apps/os/link.ld](../apps/os/link.ld), the write-back pool follows `.bss` and `.heap`, and the optional 2 MiB non-cacheable pool occupies `0x41c0_0000`–`0x41e0_0000`.

The table constructor ([platform/a733-smp-cached/memory.c](../platform/a733-smp-cached/memory.c)) runs once on core 0 at Exception Level 3 (EL3) with interrupts masked and both translation regimes off. It assigns the non-cacheable block identical attributes in EL3 (Non-secure physical space) and Exception Level 1 (EL1), excludes the Secure monitor block at EL1, publishes tables before secondary-core release and refuses any call after translation is enabled. Pool attributes stay immutable at runtime.

## Device preparation waits for all eight cores

All eight cores finish the pre-scheduler synchronization check in [apps/os/platform.c](../apps/os/platform.c) before core 0 prepares devices. `a733_smp_device_preparation_admitted()` returns true only on core 0 at EL1 with translation and caches enabled, interrupts masked, all eight cores past the check, `ucPrimaryCoreInitDoneFlag` still clear and the startup deadline unexpired. Secondary cores stay parked behind that flag until core 0 starts the scheduler, so boot preparation runs single-threaded.

## Check and limitations

`checks/cached-device-reservations.py` links `memory.c`, `apps/os/platform.c` and the pool allocator with `apps/os/link.ld` and executes them on eight QEMU CPUs. Every core translates both pools and their boundaries at EL3 and EL1, and the check verifies active-regime refusal, `a733_smp_device_preparation_admitted()` refusals and permanent retention of one lease per pool ([cached-device-reservations.jsonl](evidence/cached-device-reservations.jsonl)). Emulator checks do not establish physical cache coherence, and local pools remain writable at EL0.
