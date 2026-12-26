# Offline GPU compute contexts

The compute-context builder
([include/pvr_compute_context.h](../include/pvr_compute_context.h),
[drivers/gpu/pvr_compute_context.c](../drivers/gpu/pvr_compute_context.c))
constructs the firmware record that links one compute queue to its
context-switch register state, Client Command Control Buffer (CCCB), and GPU
virtual address space. Its binary layout matches the pinned PowerVR Linux
driver. It runs in the integrated A733 OS compute queue
(`drivers/gpu/pvr_compute_queue.c` and `platform/a733/gpu_queue.c`) on every
compute context creation, reopen, and recovery restart on ports 3-1 and 3-3.
[GPU status](status/gpu.md)

`pvr_compute_context_build` accepts a `struct pvr_compute_config` and five
caller-owned buffer descriptors (`struct pvr_compute_buffer[5]`). It writes
only the 232-byte compute context and the 4-byte firmware register-state word.
It performs no memory allocation, callbacks, hardware I/O, or queue submission.

## Validate the complete offline bundle before writing

Each descriptor supplies a CPU pointer, an exact byte length, and a firmware
virtual address inside the 16 MiB MIPS heap starting at `0xc0000000`.

| Object | Bytes | Builder action |
| --- | ---: | --- |
| `PVR_COMPUTE_CONTEXT` | 232 | Zero and fill the 152-byte common context, 56 bytes of seven switch registers, and 24-byte zero tail |
| `PVR_COMPUTE_STATE` | 4 | Zero the firmware context-state flags |
| `PVR_COMPUTE_CONTROL` | 32 | Reference its firmware address and leave its bytes untouched |
| `PVR_COMPUTE_COMMANDS` | Power of two, 256 through 32,768 | Reference its firmware address and leave its bytes untouched |
| `PVR_COMPUTE_VM` | 32 | Validate offline structure and reference its firmware address |

The 152-byte common context (`pvr_fw_common_context_fill`) records the client
ring control and command addresses, the firmware state address, compute data
master number `4`, priority, context ID, firmware accounting PID and the firmware's
30,000 ms hardware-recovery timeout constant. That firmware constant is
independent of the shorter OS job deadlines enforced by the compute queue.

The builder accepts only A733 BVNC `36.56.104.183` and priority values `0`
(low), `1` (normal), or `2` (high). Privileged admission owns priority policy
and unique context identifiers (zero is a valid identifier).

Firmware addresses require 8-byte alignment, except the 4-byte register state
requires 4-byte alignment. Every CPU span and firmware span must be disjoint
from every other object, and CPU spans must also be disjoint from the `config`
and descriptor-array inputs. CPU byte buffers may be unaligned while typed C
input structs require standard C alignment.

The 32-byte firmware Virtual Memory (VM) record must hold a nonzero,
4 KiB-aligned page-catalogue physical address below 2³⁶ and outside the
reserved MIPS boot range (`0x1fc00000` through `0x1fc03fff`), with zero bytes
after the catalogue-register field. For a fresh VM built by the
[GPU VM builder](gpu-vm.md) (`live_root == 0`), the catalogue-register field
must hold the `UINT32_MAX` unallocated marker. When attaching an additional
context to a live VM (`live_root != 0`), the builder verifies that the VM
record's catalogue physical address matches `live_root` and leaves the
firmware-owned register field untouched.

All validation runs before any byte is written. Refusal leaves every output
buffer untouched.

## Context-switch programs remain a trusted producer requirement

The seven 64-bit switch registers in `config->switch_registers` follow the
pinned firmware order: context PDS0, context PDS1, terminate PDS, terminate
PDS1, resume PDS0, context PDS0 B, and resume PDS0 B. Programmable Data
Sequencer (PDS) programs run on the GPU to store, terminate, and resume shared
registers if hardware preempts a compute task.

These seven words are encoded hardware register images produced by
[pvr_compute_programs_build](gpu-compute-programs.md) instead of raw GPU
virtual addresses. Copying them into the context record does not verify the
referenced PDS or Unified Shading Cluster (USC) shader bytes. The caller and
offline program builder remain responsible for allocating, mapping, and
cleaning those GPU buffers.

## Publication and attachment require separate ownership protocols

Before calling `pvr_compute_context_build`, the platform must reserve all
backing pages, enforce firmware heap layout, establish CPU-to-physical and
MIPS mappings, and exclude conflicting physical aliases. The caller formats the
client command control block separately through the
[client command transport](gpu-cccb.md) using the compute context's firmware
address, and keeps all five objects and all referenced page tables and PDS/USC
buffers pinned until jobs finish and firmware context `CLEANUP` completes.
Never overwrite a compute context or its 4-byte register-state word while
firmware owns it.

## Verification scope

`drivers/gpu/pvr_compute_context.c` is linked into `sunstone-a733-os-core`
whenever `SUNSTONE_GPU=ON` and into the QEMU `gpu-service-model` targets
(`cmake/gpu.cmake`). Board compute runs on ports 3-1 and 3-3 exercise it on
every compute context creation, multi-context attach, reopen, and recovery
restart. Historical standalone host check results comparing all 236 output
bytes against the pinned Linux initializers
([pvr_queue.c](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination/pvr_queue.c),
[pvr_context.c](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination/pvr_context.c))
and testing 42 refusal cases are archived in
[evidence/gpu-compute-context.jsonl](evidence/gpu-compute-context.jsonl). Those
standalone checks were removed from the active host suite.
