# A733 compute context program producer

This reference document traces the upstream Mesa and Linux driver sources that
govern SunstoneOS's [native context-program builder](gpu-compute-programs.md)
for PowerVR BXM-4-64 revision `36.56.104.183`. The builder emits Programmable
Data Sequencer (PDS) programs and context-switch register images and embeds
reproduced Unified Shading Cluster (USC) store/load binaries. The OS
[compute queue](designs/gpu-compute-queue.md) (`drivers/gpu/pvr_compute_queue.c`
and `platform/a733/gpu_queue.c`) combines those programs with the GPU virtual
memory and compute-context builders and runs them on physical A733 boards
(ports 3-1 and 3-3). [GPU status](status/gpu.md)

Upstream Mesa is pinned to revision `86c7176d2dd0065555521bf8c61f208bf53c75d6`,
and the board Linux driver reference is pinned to
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`. Cached source archives and SHA-256
manifests live under `~/.cache/sunstoneos/sources/gpu-compute-producer/`.

## The published profile matches the A733 identity

Mesa's [BXM-4-64 profile](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/common/device_info/bxm-4-64.h)
explicitly lists `36.56.104.183` with one cluster per core, 512-bit (64-byte)
cache lines, up to three architectural slave cores, multicore capability,
enhancements 35421 and 45493, and no compute Morton capability. Those flags
select the ordinary shared-register load path and disable the software compute
PDS barrier workaround.

The pinned PowerVR firmware footer metadata agrees on the common-store size,
cluster count, cache-line width, and maximum slave count. On physical silicon,
the [native mode observer](gpu-compute-mode.md) reads hardware registers
`0xf308` and `0xf300` after power-on and confirms that the A733 implements one
primary compute core (`MC1`).

PDS programs launch the small USC shaders that save and restore shared
registers on context switch. Both streams must be populated before the
[offline compute context](gpu-compute-context.md) can execute compute work.

## State storage has concrete source-derived sizes

Mesa's [hardware size definitions](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/csbgen/rogue/lls.xml)
and [allocation helpers](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/include/hwdef/rogue_hw_utils.h)
define the logical buffer sizes.

| Storage | Required logical size | Alignment |
| --- | ---: | ---: |
| Compute Data Master (CDM) resume state | 512 bytes | 64 bytes |
| Shared-register state A | 16,432 bytes | 64 bytes |
| Shared-register state B | 16,432 bytes | 64 bytes |
| Store and load PDS code and data (4 programs) | Generated code and data lengths | 16 bytes (cache-line aligned on upload) |
| Terminate PDS code and data (1 program) | Generated code and data lengths | 16 bytes |
| USC store and load programs | 544 and 488 bytes plus 32-byte prefetch | 64 bytes |

The CDM resume-state helper rounds the 72-byte per-core hardware record up to
a 128-byte cache-line multiple and multiplies by the architectural maximum of
four cores (`128 × 4 = 512` bytes), even on a single-core part.

Each shared-register state buffer allocates 16,384 bytes of register storage
plus a 48-byte management header (defined in
[rogue_hw_defs.h](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/include/hwdef/rogue_hw_defs.h))
that stores the active allocation count. Together the two state buffers require
32,864 logical bytes (32,896 bytes after 64-byte rounding), excluding GPU page
tables, firmware objects, and code buffers.

## Existing source generates real store, load and termination programs

Mesa's [context producer](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/vulkan/pvr_arch_job_context.c)
builds store and load programs for both state buffers plus one termination
program. Each store or load PDS data section holds two 64-bit GPU virtual
addresses: the management header base and the register storage base 48 bytes
higher. Both begin with the conditional compute-barrier prelude.

The [PDS generators](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/vulkan/pds/pvr_pds.c)
supply `pvr_pds_generate_shared_storing_program`,
`pvr_pds_generate_compute_barrier_conditional`, and
`pvr_pds_generate_fence_terminate_program`. For the A733 feature branch, both
store and load use `pvr_pds_generate_shared_storing_program` with their
respective USC shader entry points.

The USC kernels live in
[common.cl](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/pco/usclib/common.cl)
(`cs_store_sr_1024_common` and `cs_load_sr_256_common`). Mesa compiles them to
SPIR-V with `mesa_clc` and lowers them to USC instructions and temporary-register
metadata with `pco_clc`, as defined in
[uscgen/meson.build](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/pco/uscgen/meson.build).

The seven static switch-register words are packed according to
[cr.xml](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/csbgen/rogue/cr.xml)
and serialized in the order used by
[pvr_drm_job_compute.c](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/vulkan/winsys/powervr/pvr_drm_job_compute.c).
Those words encode offsets from the PDS heap base, never full GPU virtual
addresses.

## Multicore execution requires additional implementation

Mesa's [Linux device initialization](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/vulkan/winsys/powervr/pvr_drm.c)
hardcodes a single runtime core, and its PDS setup and USC shared-register
kernels omit per-core address offsets. The board kernel's
[multicore driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/modules/gpu/img-bxm/linux/rogue_km/services/server/devices/rogue/rgxmulticore.c)
enumerates physical cores via offsets `0xf308` (core count) and `0xf300`
(capabilities) with a `0x80000`-byte per-core bank stride.

SunstoneOS's [native mode observer](gpu-compute-mode.md) performs those exact
hardware reads after power-on and admits only single-core `MC1` hardware for
this producer. Supporting a future multicore PowerVR SoC would require adding
per-core shared-register addressing and per-core register-bank mappings.

## Native generation and OS integration

[drivers/gpu/pvr_compute_programs.c](../drivers/gpu/pvr_compute_programs.c)
implements the native PDS emitters, register packers, and embedded USC binaries
verified against Mesa by `checks/pvr-compute-programs.py`
([reproduction steps](gpu-compute-programs.md#compiler-reproduction-and-source-comparison)).
In the integrated OS image, `platform/a733/gpu_queue.c` allocates the backing
pages from the memory ledger, calls the program, VM, and compute-context
builders, publishes the buffers, and runs compute workloads on the board.
Recovery when external GPU Direct Memory Access (DMA) remains active during an
unacknowledged hang remains open.
