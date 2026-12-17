# Cached eight-core device reservations

An image can reserve a write-back and a non-cacheable pool for device buffers
inside the OS's own memory. Both pools are optional: without a pool size the
linker reserves no bytes, and the OS images then give device memory from the
[large-memory ledger](designs/large-app-regions.md).

[The link script](../apps/os/link.ld) places the write-back pool after the
image's BSS and the non-cacheable pool, one complete 2 MiB block, at
`0x41c00000..0x41e00000`. Code, ordinary driver state, all EL1 stacks and
write-back allocations end before the non-cacheable block. The link fails when
they do not.

[The table constructor](../platform/a733-smp-cached/memory.c) runs on core 0
at EL3 with interrupts masked and both translation regimes cold. It builds the
complete EL3 and EL1 profiles and gives the non-cacheable block the same memory
attribute in both. EL3 selects the nonsecure physical address space for that
block. EL1 cannot access the secure monitor through the pools. Table
publication precedes secondary release and cache adoption, and a later call
refuses because a regime is active. The attributes of a pool never change at
runtime.

## Device preparation waits for all eight cores

All eight cores complete the pre-scheduler check in
[apps/os/platform.c](../apps/os/platform.c) before core 0 prepares any device.
`a733_smp_device_preparation_admitted()` tells device code whether that point
has been reached. It requires core 0 at EL1 with translation and caches on and
interrupts masked, all eight cores through the check, the kernel's release flag
still clear, and the startup deadline not passed. The other cores stay behind
the kernel's release flag until core 0 starts the scheduler, so preparation
runs alone.

## Check

`checks/cached-device-reservations.py` links the table constructor, the
pre-scheduler check and the pool allocator with the OS's link script and runs
them on eight QEMU CPUs. Every core translates both pools and their borders at
EL3 and EL1. The check also requires the refusal of a table construction
while a regime is active, the refusals of
`a733_smp_device_preparation_admitted()`, and one unreleasable lease in each
pool.
Earlier results are in
[cached-device-reservations.jsonl](evidence/cached-device-reservations.jsonl).

Register readbacks, software barriers and retained allocations do not show
physical cache coherence, and the mappings do not isolate EL0 code from the
pools.
