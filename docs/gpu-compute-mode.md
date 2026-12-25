# Native core-count admission for A733 computation

The Allwinner A733 contains a PowerVR **BXM-4-64 MC1**, a single-core graphics
processing unit (GPU). The native GPU backend
([platform/a733/gpu_backend.c](../platform/a733/gpu_backend.c)) reads the
hardware core-count and capability registers through
[drivers/gpu/pvr_compute_mode.c](../drivers/gpu/pvr_compute_mode.c)
([include/pvr_compute_mode.h](../include/pvr_compute_mode.h)) immediately after
power-on and before starting firmware. The GPU service requires that single-core
(`MC1`) admission before booting firmware on every OS GPU open. Board runs on
ports 3-1 and 3-3 exercise this check on every compute and graphics boot,
confirming the single-core A733 profile on physical silicon.
[GPU status](status/gpu.md)

The A733 User Manual V1.00 (pinned as `a733-user-manual-1.00`, SHA-256
`cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`) names MC1
in its overview and block diagram and assigns GPU0 to memory-mapped I/O (MMIO)
range `0x01800000` through `0x0188ffff`. MC1 refers solely to the single GPU
core and is unrelated to the SoC's eight ARM CPU cores.

## Hardware observations bind to retained power ownership

After the GPU power domain turns on with a held resource lease token, the
native backend checks the Branch/Version/Number-of-cores/Configuration (BVNC)
hardware identity register (`36.56.104.183`) and then performs two reads
matching the pinned board
[core-discovery implementation](https://raw.githubusercontent.com/orangepi-xunlong/linux-orangepi/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/modules/gpu/img-bxm/linux/rogue_km/services/server/devices/rogue/rgxmulticore.c).

| Register offset | Access | Meaning |
| --- | --- | --- |
| `0xf308` (`PVR_COMPUTE_MODE_SYSTEM`) | One 32-bit read | Physical GPU core count |
| `0xf300` (`PVR_COMPUTE_MODE_CAPABILITIES`) | One 64-bit read | First core's capabilities and identifier |

`pvr_compute_mode_count` accepts a count of `1` and advances the observation to
`PVR_COMPUTE_MODE_COUNTED`. A count of `0` or greater than `15` latches
`PVR_COMPUTE_MODE_COUNT`. A count from `2` through `15` latches
`PVR_COMPUTE_MODE_MULTICORE_REQUIRED` without reading the capability register
or touching any secondary core register bank.

Once the count equals `1`, `pvr_compute_mode_capabilities` verifies that both
compute capability (bit 4) and primary capability (bit 3) are set (`0x18`).
Bits 0–2 hold the capability identifier, and reserved upper bits are retained
for diagnostics without blocking admission, matching the reference driver.

Each backend power poll performs at most one identity, core-count, or
capability read under the `OPEN` deadline. The CPU must execute at Exception
Level 1 (EL1) with the Memory Management Unit (MMU) and data cache enabled and
pinned identity `Device-nGnRnE` mappings for every allowlisted GPU page,
including `0x0180f000`.

The `struct pvr_compute_mode` record binds the observed BVNC, core count,
capabilities, power resource token, and service epoch together. Calling
`pvr_compute_mode_valid` checks that the current backend lifecycle, platform
`ON` state, delegated lease token, and service epoch still match that
observation without issuing additional GPU reads. Because `power_begin` resets
`b->mode` on every new power-on, changing ownership, resetting firmware, or
reopening forces a fresh physical check. Any failure retains power and memory
ownership for controlled recovery.

When a compute queue is attached, `pvr_gpu_service_init` requires a non-null
`compute_mode` callback. The worker invokes it after power enable and before
firmware startup. The native backend installs this callback automatically.

## MC1 uses the single-core context and command layout

Offline context construction ([gpu-compute-programs.md](gpu-compute-programs.md))
builds the single-core (`MC1`) shared-register store and load programs before
powering the GPU, and post-power admission confirms that the hardware matches
that profile. Because there is only one GPU core, shared-register state buffers
need no per-core address stride, while the 512-byte Compute Data Master (CDM)
resume allocation retains the architecture's four-core maximum layout.

The PowerVR architecture supports multicore BXM variants with a register-bank
stride of `0x80000` bytes (`1 << 19`) and up to three slave cores. Mesa's
shared-register Unified Shading Cluster (USC) store/load kernels and
Programmable Data Sequencer (PDS) setup assume a single core and lack per-core
address adjustments. Explicitly refusing any physical count above one ensures
that a future multicore part fails visibly instead of running single-core
context-switch programs against multiple cores.

## Verification scope

`drivers/gpu/pvr_compute_mode.c` is linked into `sunstone-a733-os-core`
whenever `SUNSTONE_GPU=ON` and into the QEMU `gpu-service-model` targets
(`cmake/gpu.cmake`). Every integrated OS GPU boot on ports 3-1 and 3-3 runs
the live `0xf308` and `0xf300` hardware reads during `OPEN`. Historical
standalone host unit-check results covering malformed counts, multicore
refusal, token/epoch mismatch, and deadline expiry are archived in
[evidence/gpu-compute-mode.jsonl](evidence/gpu-compute-mode.jsonl). Those
standalone checks were removed from the active host suite.
